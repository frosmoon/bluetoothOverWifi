#include <ntddk.h>
#include <wdmsec.h>
#include <wdf.h>
#include <bthdef.h>
#include <bthxddi.h>

#define FILE_DEVICE_VBTH 0x8000
#define IOCTL_VBTH_BRIDGE_READ  CTL_CODE(FILE_DEVICE_VBTH, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VBTH_BRIDGE_WRITE CTL_CODE(FILE_DEVICE_VBTH, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VBTH_BRIDGE_ENABLE_RADIO CTL_CODE(FILE_DEVICE_VBTH, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define VBTH_MAX_INBOUND_ACL_PACKETS 512
#define VBTH_MAX_INBOUND_ACL_BYTES (2u * 1024u * 1024u)
#define VBTH_MAX_INBOUND_EVENT_PACKETS 256

// Size of the HCI header ([DataLen:4][Type:1]) in front of Data
#define HCI_HDR_SIZE ((size_t)FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data))

//
// Per-PnP-device context. Only the PnP device's own callbacks touch this.
//
typedef struct _DEVICE_CONTEXT {
    WDFQUEUE     BthEventReadQueue; // parked BTHX event reads
    WDFQUEUE     BthAclReadQueue;   // parked BTHX ACL reads
    WDFQUEUE     BthWriteQueue;     // BthPort writes waiting for bridge reads
    BTHX_VERSION Version;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

typedef struct _VBTH_CHILD_DESCRIPTION {
    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER Header;
    ULONG Instance;
} VBTH_CHILD_DESCRIPTION, *PVBTH_CHILD_DESCRIPTION;

typedef struct _VBTH_QUEUED_PACKET {
    LIST_ENTRY Link;
    UCHAR Type;
    ULONG DataLen;
    UCHAR Data[1];
} VBTH_QUEUED_PACKET, *PVBTH_QUEUED_PACKET;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetDeviceContext)

//
// Driver-wide state shared between the PnP device and the control device.
// The control device lives for the whole driver lifetime, the PnP device can
// come and go, so neither side may keep raw pointers into the other.
// Everything here is protected by Lock and cleared by the corresponding cleanup/unload callbacks.
//
static struct {
    WDFSPINLOCK Lock;
    WDFDEVICE   MainDevice;       // NULL when no PnP device is present
    WDFDEVICE   ControlDevice;    // deleted by the driver unload callback
    WDFCHILDLIST ChildList;        // Bluetooth PDO is added after phone connection
    WDFQUEUE    BthEventReadQueue;// owned by MainDevice
    WDFQUEUE    BthAclReadQueue;  // owned by MainDevice
    WDFQUEUE    BthWriteQueue;    // owned by MainDevice
    WDFQUEUE    BridgeReadQueue;  // owned by the control device
    LIST_ENTRY  InboundEventPackets;
    LIST_ENTRY  InboundAclPackets;
    ULONG       InboundEventCount;
    ULONG       InboundAclCount;
    ULONG       InboundAclBytes;
} g_Vbth;

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD VirtualBthEvtDeviceAdd;
EVT_WDF_CHILD_LIST_CREATE_DEVICE VirtualBthEvtChildListCreateDevice;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL VirtualBthEvtChildIoDeviceControl;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL VirtualBthEvtIoDeviceControl;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BridgeEvtIoDeviceControl;
EVT_WDF_OBJECT_CONTEXT_CLEANUP MainDeviceCleanup;
EVT_WDF_OBJECT_CONTEXT_CLEANUP BthQueueCleanup;
EVT_WDF_OBJECT_CONTEXT_CLEANUP BridgeQueueCleanup;
EVT_WDF_DRIVER_UNLOAD VirtualBthEvtDriverUnload;
EVT_WDF_IO_QUEUE_IO_CANCELED_ON_QUEUE QueueEvtIoCanceledOnQueue;
EVT_WDF_FILE_CLEANUP BridgeEvtFileCleanup;
EVT_WDF_DEVICE_RELEASE_HARDWARE MainDeviceReleaseHardware;

static VOID DeliverQueuedIncoming(VOID);
static NTSTATUS SetRadioAbsent(VOID);

static VOID ClearInboundPackets(VOID)
{
    LIST_ENTRY localList;
    InitializeListHead(&localList);
    WdfSpinLockAcquire(g_Vbth.Lock);
    while (!IsListEmpty(&g_Vbth.InboundEventPackets))
        InsertTailList(&localList, RemoveHeadList(&g_Vbth.InboundEventPackets));
    while (!IsListEmpty(&g_Vbth.InboundAclPackets))
        InsertTailList(&localList, RemoveHeadList(&g_Vbth.InboundAclPackets));
    g_Vbth.InboundEventCount = 0;
    g_Vbth.InboundAclCount = 0;
    g_Vbth.InboundAclBytes = 0;
    WdfSpinLockRelease(g_Vbth.Lock);

    while (!IsListEmpty(&localList)) {
        PLIST_ENTRY entry = RemoveHeadList(&localList);
        ExFreePoolWithTag(CONTAINING_RECORD(entry, VBTH_QUEUED_PACKET, Link), 'hBtV');
    }
}

static NTSTATUS QueueIncomingPacket(UCHAR Type, PUCHAR Data, ULONG DataLen)
{
    PVBTH_QUEUED_PACKET packet;
    LIST_ENTRY *list;
    SIZE_T allocationSize;
    NTSTATUS status = STATUS_SUCCESS;

    if ((Type == HciPacketEvent && DataLen > 257) ||
        (Type == HciPacketAclData && DataLen > 4096) ||
        (Type != HciPacketEvent && Type != HciPacketAclData)) {
        return STATUS_INVALID_BUFFER_SIZE;
    }
    allocationSize = FIELD_OFFSET(VBTH_QUEUED_PACKET, Data) + DataLen;
    packet = (PVBTH_QUEUED_PACKET)ExAllocatePoolWithTag(NonPagedPoolNx, allocationSize, 'hBtV');
    if (packet == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    packet->Type = Type;
    packet->DataLen = DataLen;
    RtlCopyMemory(packet->Data, Data, DataLen);

    WdfSpinLockAcquire(g_Vbth.Lock);
    if (Type == HciPacketEvent) {
        if (g_Vbth.InboundEventCount >= VBTH_MAX_INBOUND_EVENT_PACKETS) {
            status = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            list = &g_Vbth.InboundEventPackets;
            InsertTailList(list, &packet->Link);
            g_Vbth.InboundEventCount++;
        }
    } else if (g_Vbth.InboundAclCount >= VBTH_MAX_INBOUND_ACL_PACKETS ||
               DataLen > VBTH_MAX_INBOUND_ACL_BYTES - g_Vbth.InboundAclBytes) {
        status = STATUS_INSUFFICIENT_RESOURCES;
    } else {
        list = &g_Vbth.InboundAclPackets;
        InsertTailList(list, &packet->Link);
        g_Vbth.InboundAclCount++;
        g_Vbth.InboundAclBytes += DataLen;
    }
    WdfSpinLockRelease(g_Vbth.Lock);

    if (!NT_SUCCESS(status)) {
        KdPrint(("VBTH: inbound %s queue full/oversized (%lu bytes) -> 0x%08X\n",
                 Type == HciPacketEvent ? "event" : "ACL", DataLen, status));
        ExFreePoolWithTag(packet, 'hBtV');
        return status;
    }
    DeliverQueuedIncoming();
    return STATUS_SUCCESS;
}

static VOID DeliverQueuedIncoming(VOID)
{
    for (;;) {
        WDFREQUEST readReq = NULL;
        PVBTH_QUEUED_PACKET packet = NULL;
        WDFQUEUE readQueue = NULL;
        NTSTATUS status = STATUS_NO_MORE_ENTRIES;
        WDFMEMORY outMemory = NULL;
        PBTHX_HCI_READ_WRITE_CONTEXT outCtx;
        size_t outSize = 0;
        size_t needed;

        WdfSpinLockAcquire(g_Vbth.Lock);
        if (!IsListEmpty(&g_Vbth.InboundEventPackets) && g_Vbth.BthEventReadQueue != NULL) {
            readQueue = g_Vbth.BthEventReadQueue;
            status = WdfIoQueueRetrieveNextRequest(readQueue, &readReq);
            if (NT_SUCCESS(status)) {
                packet = CONTAINING_RECORD(RemoveHeadList(&g_Vbth.InboundEventPackets),
                                           VBTH_QUEUED_PACKET, Link);
                g_Vbth.InboundEventCount--;
            }
        }
        if (packet == NULL && !IsListEmpty(&g_Vbth.InboundAclPackets) &&
            g_Vbth.BthAclReadQueue != NULL) {
            readQueue = g_Vbth.BthAclReadQueue;
            status = WdfIoQueueRetrieveNextRequest(readQueue, &readReq);
            if (NT_SUCCESS(status)) {
                packet = CONTAINING_RECORD(RemoveHeadList(&g_Vbth.InboundAclPackets),
                                           VBTH_QUEUED_PACKET, Link);
                g_Vbth.InboundAclCount--;
                g_Vbth.InboundAclBytes -= packet->DataLen;
            }
        }
        WdfSpinLockRelease(g_Vbth.Lock);

        if (packet == NULL || readReq == NULL) return;
        needed = HCI_HDR_SIZE + (size_t)packet->DataLen;
        status = WdfRequestRetrieveOutputMemory(readReq, &outMemory);
        if (NT_SUCCESS(status)) {
            outCtx = (PBTHX_HCI_READ_WRITE_CONTEXT)WdfMemoryGetBuffer(outMemory, &outSize);
            if (outSize < needed) status = STATUS_BUFFER_TOO_SMALL;
        }
        if (NT_SUCCESS(status)) {
            outCtx->DataLen = packet->DataLen;
            outCtx->Type = packet->Type;
            RtlCopyMemory(outCtx->Data, packet->Data, packet->DataLen);
            WdfRequestCompleteWithInformation(readReq, STATUS_SUCCESS, needed);
        } else {
            KdPrint(("VBTH: queued inbound packet %u bytes -> 0x%08X\n",
                     packet->DataLen, status));
            WdfRequestComplete(readReq, status);
        }
        ExFreePoolWithTag(packet, 'hBtV');
    }
}

static VOID PurgeBridgeReadQueue(VOID)
{
    WDFDEVICE controlDevice;
    WDFQUEUE queue;
    WdfSpinLockAcquire(g_Vbth.Lock);
    controlDevice = g_Vbth.ControlDevice;
    if (controlDevice != NULL) WdfObjectReference(controlDevice);
    queue = (controlDevice != NULL) ? g_Vbth.BridgeReadQueue : NULL;
    WdfSpinLockRelease(g_Vbth.Lock);
    if (queue != NULL) WdfIoQueuePurgeSynchronously(queue);
    if (controlDevice != NULL) WdfObjectDereference(controlDevice);
}

static VOID PurgeBthQueues(PDEVICE_CONTEXT devCtx)
{
    if (devCtx->BthEventReadQueue != NULL)
        WdfIoQueuePurgeSynchronously(devCtx->BthEventReadQueue);
    if (devCtx->BthAclReadQueue != NULL)
        WdfIoQueuePurgeSynchronously(devCtx->BthAclReadQueue);
    if (devCtx->BthWriteQueue != NULL)
        WdfIoQueuePurgeSynchronously(devCtx->BthWriteQueue);
}

VOID QueueEvtIoCanceledOnQueue(WDFQUEUE Queue, WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(Queue);
    // KMDF owns cancellation while the request is in a manual queue; marking
    // it cancelable again would conflict with queue ownership.
    WdfRequestComplete(Request, STATUS_CANCELLED);
}

VOID BridgeEvtFileCleanup(WDFFILEOBJECT FileObject)
{
    UNREFERENCED_PARAMETER(FileObject);
    // Closing either control handle ends the single bridge session.
    (VOID)SetRadioAbsent();
}

NTSTATUS MainDeviceReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    PDEVICE_CONTEXT devCtx = GetDeviceContext(Device);
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PurgeBthQueues(devCtx);
    PurgeBridgeReadQueue();
    ClearInboundPackets();
    return STATUS_SUCCESS;
}

static NTSTATUS SetRadioPresent(VOID)
{
    WDFDEVICE mainDevice;
    WDFDEVICE controlDevice;
    WDFCHILDLIST childList;
    WDFQUEUE bridgeQueue;
    PDEVICE_CONTEXT devCtx;
    VBTH_CHILD_DESCRIPTION childDesc;
    NTSTATUS status;

    WdfSpinLockAcquire(g_Vbth.Lock);
    mainDevice = g_Vbth.MainDevice;
    if (mainDevice != NULL) WdfObjectReference(mainDevice);
    controlDevice = g_Vbth.ControlDevice;
    if (controlDevice != NULL) WdfObjectReference(controlDevice);
    childList = g_Vbth.ChildList;
    bridgeQueue = g_Vbth.BridgeReadQueue;
    devCtx = (mainDevice != NULL) ? GetDeviceContext(mainDevice) : NULL;
    WdfSpinLockRelease(g_Vbth.Lock);
    if (mainDevice == NULL || childList == NULL || controlDevice == NULL || devCtx == NULL) {
        if (controlDevice != NULL) WdfObjectDereference(controlDevice);
        if (mainDevice != NULL) WdfObjectDereference(mainDevice);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    // PurgeSynchronously leaves each queue stopped. Restart them before
    // reporting the child present so BthPort and the bridge can post I/O.
    WdfIoQueueStart(devCtx->BthEventReadQueue);
    WdfIoQueueStart(devCtx->BthAclReadQueue);
    WdfIoQueueStart(devCtx->BthWriteQueue);
    if (bridgeQueue != NULL) WdfIoQueueStart(bridgeQueue);

    RtlZeroMemory(&childDesc, sizeof(childDesc));
    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER_INIT(&childDesc.Header, sizeof(childDesc));
    childDesc.Instance = 1;
    status = WdfChildListAddOrUpdateChildDescriptionAsPresent(
        childList, &childDesc.Header, NULL);
    WdfObjectDereference(controlDevice);
    WdfObjectDereference(mainDevice);
    return status;
}

static NTSTATUS SetRadioAbsent(VOID)
{
    WDFCHILDLIST childList;
    WDFDEVICE mainDevice;
    VBTH_CHILD_DESCRIPTION childDesc;
    NTSTATUS status;

    WdfSpinLockAcquire(g_Vbth.Lock);
    childList = g_Vbth.ChildList;
    mainDevice = g_Vbth.MainDevice;
    if (mainDevice != NULL) WdfObjectReference(mainDevice);
    WdfSpinLockRelease(g_Vbth.Lock);
    if (childList == NULL || mainDevice == NULL) {
        if (mainDevice != NULL) WdfObjectDereference(mainDevice);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    PurgeBridgeReadQueue();
    PurgeBthQueues(GetDeviceContext(mainDevice));
    ClearInboundPackets();

    RtlZeroMemory(&childDesc, sizeof(childDesc));
    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER_INIT(&childDesc.Header, sizeof(childDesc));
    childDesc.Instance = 1;
    status = WdfChildListUpdateChildDescriptionAsMissing(childList, &childDesc.Header);
    WdfObjectDereference(mainDevice);
    return status;
}

VOID VirtualBthEvtChildIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
)
{
    WDFDEVICE child = WdfIoQueueGetDevice(Queue);
    WDFDEVICE parent = WdfPdoGetParent(child);
    WDF_REQUEST_FORWARD_OPTIONS options;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(IoControlCode);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    WDF_REQUEST_FORWARD_OPTIONS_INIT(&options);
    options.Flags = WDF_REQUEST_FORWARD_OPTION_SEND_AND_FORGET;
    status = WdfRequestForwardToParentDeviceIoQueue(
        Request, WdfDeviceGetDefaultQueue(parent), &options);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
    }
}

NTSTATUS VirtualBthEvtChildListCreateDevice(
    WDFCHILDLIST ChildList,
    PWDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER IdentificationDescription,
    PWDFDEVICE_INIT ChildInit
)
{
    UNICODE_STRING deviceId = RTL_CONSTANT_STRING(L"VirtualBth\\Radio");
    UNICODE_STRING instanceId = RTL_CONSTANT_STRING(L"0000");
    UNICODE_STRING compatibleId = RTL_CONSTANT_STRING(L"MS_BTHX_BTHMINI");
    UNICODE_STRING deviceText = RTL_CONSTANT_STRING(L"Virtual Bluetooth Radio");
    WDFDEVICE child;
    WDF_IO_QUEUE_CONFIG queueCfg;
    WDF_DEVICE_PNP_CAPABILITIES pnpCaps;
    WDF_DEVICE_POWER_CAPABILITIES powerCaps;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(IdentificationDescription);

    status = WdfPdoInitAssignDeviceID(ChildInit, &deviceId);
    if (!NT_SUCCESS(status)) return status;
    status = WdfPdoInitAssignInstanceID(ChildInit, &instanceId);
    if (!NT_SUCCESS(status)) return status;
    status = WdfPdoInitAddHardwareID(ChildInit, &deviceId);
    if (!NT_SUCCESS(status)) return status;
    status = WdfPdoInitAddCompatibleID(ChildInit, &compatibleId);
    if (!NT_SUCCESS(status)) return status;

    // The Microsoft Bluetooth serial bus sample creates the function PDO as
    // a bus-extender device and identifies it through MS_BTHX_BTHMINI.
    WdfDeviceInitSetDeviceType(ChildInit, FILE_DEVICE_BUS_EXTENDER);
    status = WdfPdoInitAddDeviceText(ChildInit, &deviceText, &deviceText, 0x0409);
    if (!NT_SUCCESS(status)) return status;
    WdfPdoInitSetDefaultLocale(ChildInit, 0x0409);
    WdfPdoInitAllowForwardingRequestToParent(ChildInit);

    status = WdfDeviceCreate(&ChildInit, WDF_NO_OBJECT_ATTRIBUTES, &child);
    if (!NT_SUCCESS(status)) return status;

    WDF_DEVICE_PNP_CAPABILITIES_INIT(&pnpCaps);
    pnpCaps.Removable = WdfFalse;
    pnpCaps.SurpriseRemovalOK = WdfTrue;
    pnpCaps.Address = 1;
    pnpCaps.UINumber = 1;
    WdfDeviceSetPnpCapabilities(child, &pnpCaps);

    // This transport has no suspend/wake implementation. Keep the radio in
    // D0 while Windows is working and report D3 for system sleep/shutdown.
    WDF_DEVICE_POWER_CAPABILITIES_INIT(&powerCaps);
    powerCaps.DeviceD1 = WdfFalse;
    powerCaps.DeviceD2 = WdfFalse;
    powerCaps.WakeFromD0 = WdfFalse;
    powerCaps.WakeFromD1 = WdfFalse;
    powerCaps.WakeFromD2 = WdfFalse;
    powerCaps.WakeFromD3 = WdfFalse;
    powerCaps.DeviceWake = PowerDeviceUnspecified;
    powerCaps.DeviceState[PowerSystemWorking] = PowerDeviceD0;
    powerCaps.DeviceState[PowerSystemSleeping1] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemSleeping2] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemSleeping3] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemHibernate] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemShutdown] = PowerDeviceD3;
    WdfDeviceSetPowerCapabilities(child, &powerCaps);

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueCfg, WdfIoQueueDispatchParallel);
    // The Bluetooth core queries version/capabilities before this PDO starts.
    queueCfg.PowerManaged = WdfFalse;
    queueCfg.EvtIoDeviceControl = VirtualBthEvtChildIoDeviceControl;
    status = WdfIoQueueCreate(child, &queueCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) return status;

    UNREFERENCED_PARAMETER(ChildList);
    return STATUS_SUCCESS;
}

VOID MainDeviceCleanup(WDFOBJECT Object)
{
    ClearInboundPackets();
    WdfSpinLockAcquire(g_Vbth.Lock);
    if (g_Vbth.MainDevice == (WDFDEVICE)Object) {
        g_Vbth.MainDevice = NULL;
        g_Vbth.ChildList = NULL;
    }
    WdfSpinLockRelease(g_Vbth.Lock);
}

VOID BthQueueCleanup(WDFOBJECT Object)
{
    WdfSpinLockAcquire(g_Vbth.Lock);
    if (g_Vbth.BthEventReadQueue == (WDFQUEUE)Object) g_Vbth.BthEventReadQueue = NULL;
    if (g_Vbth.BthAclReadQueue == (WDFQUEUE)Object) g_Vbth.BthAclReadQueue = NULL;
    if (g_Vbth.BthWriteQueue == (WDFQUEUE)Object) g_Vbth.BthWriteQueue = NULL;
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

VOID VirtualBthEvtDriverUnload(WDFDRIVER Driver)
{
    WDFDEVICE controlDevice;
    UNREFERENCED_PARAMETER(Driver);

    controlDevice = NULL;
    if (g_Vbth.Lock != NULL) {
        WdfSpinLockAcquire(g_Vbth.Lock);
        controlDevice = g_Vbth.ControlDevice;
        g_Vbth.ControlDevice = NULL;
        WdfSpinLockRelease(g_Vbth.Lock);
    }

    if (controlDevice != NULL) WdfObjectDelete(controlDevice);
}

// Pair queued BthPort writes with bridge reads. Both queues are manual and
// access to their pairwise dequeue is serialized by g_Vbth.Lock.
static VOID DeliverQueuedWrites(VOID)
{
    for (;;) {
        WDFREQUEST writeReq = NULL;
        WDFREQUEST bridgeReq = NULL;
        WDFQUEUE writeQueue;
        WDFQUEUE bridgeQueue;
        NTSTATUS status;
        NTSTATUS requeueStatus = STATUS_SUCCESS;
        WDFMEMORY inMemory = NULL;
        WDFMEMORY writtenMemory = NULL;
        PBTHX_HCI_READ_WRITE_CONTEXT inCtx;
        PULONG bytesWritten;
        size_t inSize = 0;
        size_t writtenSize = 0;
        PVOID outBuffer = NULL;
        size_t outSize = 0;
        size_t needed;
        ULONG payloadLen;
        UCHAR packetType;

        WdfSpinLockAcquire(g_Vbth.Lock);
        writeQueue = g_Vbth.BthWriteQueue;
        bridgeQueue = g_Vbth.BridgeReadQueue;
        if (writeQueue == NULL || bridgeQueue == NULL) {
            WdfSpinLockRelease(g_Vbth.Lock);
            return;
        }
        status = WdfIoQueueRetrieveNextRequest(writeQueue, &writeReq);
        if (NT_SUCCESS(status)) {
            status = WdfIoQueueRetrieveNextRequest(bridgeQueue, &bridgeReq);
            if (!NT_SUCCESS(status)) {
                // Restore the write to its queue until a bridge read arrives.
                requeueStatus = WdfRequestForwardToIoQueue(writeReq, writeQueue);
                if (NT_SUCCESS(requeueStatus)) writeReq = NULL;
            }
        }
        WdfSpinLockRelease(g_Vbth.Lock);

        if (!NT_SUCCESS(requeueStatus)) {
            KdPrint(("VBTH: IOCTL 0x%08X requeue -> 0x%08X\n",
                     IOCTL_BTHX_WRITE_HCI, requeueStatus));
            WdfRequestComplete(writeReq, requeueStatus);
            return;
        }
        if (writeReq == NULL || bridgeReq == NULL) {
            return;
        }

        status = WdfRequestRetrieveInputMemory(writeReq, &inMemory);
        if (NT_SUCCESS(status)) {
            inCtx = (PBTHX_HCI_READ_WRITE_CONTEXT)WdfMemoryGetBuffer(inMemory, &inSize);
            if (inSize < HCI_HDR_SIZE || inCtx->DataLen > inSize - HCI_HDR_SIZE) {
                status = STATUS_BUFFER_TOO_SMALL;
            }
        }
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputMemory(writeReq, &writtenMemory);
            if (NT_SUCCESS(status)) {
                bytesWritten = (PULONG)WdfMemoryGetBuffer(writtenMemory, &writtenSize);
                if (writtenSize < sizeof(*bytesWritten)) status = STATUS_BUFFER_TOO_SMALL;
            }
        }
        if (NT_SUCCESS(status)) {
            payloadLen = inCtx->DataLen;
            packetType = inCtx->Type;
            needed = HCI_HDR_SIZE + (size_t)payloadLen;
            status = WdfRequestRetrieveOutputBuffer(bridgeReq, needed, &outBuffer, &outSize);
        }
        if (NT_SUCCESS(status)) {
            PBTHX_HCI_READ_WRITE_CONTEXT outCtx = (PBTHX_HCI_READ_WRITE_CONTEXT)outBuffer;
            outCtx->DataLen = payloadLen;
            outCtx->Type = packetType;
            RtlCopyMemory(outCtx->Data, inCtx->Data, payloadLen);
            *bytesWritten = payloadLen;
            WdfRequestCompleteWithInformation(bridgeReq, STATUS_SUCCESS, needed);
            WdfRequestCompleteWithInformation(writeReq, STATUS_SUCCESS, sizeof(*bytesWritten));
        } else {
            KdPrint(("VBTH: IOCTL 0x%08X -> 0x%08X\n", IOCTL_BTHX_WRITE_HCI, status));
            WdfRequestComplete(bridgeReq, status);
            WdfRequestComplete(writeReq, status);
        }
    }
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
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PDEVICE_CONTEXT devCtx = GetDeviceContext(device);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t bytesReturned = 0;

    switch (IoControlCode) {
        case IOCTL_BTHX_GET_VERSION: {
            WDFMEMORY outMemory = NULL;
            size_t outSize = 0;
            PBTHX_VERSION verOut = NULL;
            status = WdfRequestRetrieveOutputMemory(Request, &outMemory);
            if (NT_SUCCESS(status)) {
                verOut = (PBTHX_VERSION)WdfMemoryGetBuffer(outMemory, &outSize);
                if (outSize < sizeof(BTHX_VERSION)) {
                    status = STATUS_BUFFER_TOO_SMALL;
                } else {
                    verOut->Version = BTHX_DDI_VERSION_1;
                    bytesReturned = sizeof(BTHX_VERSION);
                }
            }
            break;
        }

        case IOCTL_BTHX_SET_VERSION: {
            WDFMEMORY inMemory = NULL;
            size_t inSize = 0;
            PBTHX_VERSION verIn = NULL;
            status = WdfRequestRetrieveInputMemory(Request, &inMemory);
            if (NT_SUCCESS(status)) {
                verIn = (PBTHX_VERSION)WdfMemoryGetBuffer(inMemory, &inSize);
                if (inSize < sizeof(BTHX_VERSION)) {
                    status = STATUS_BUFFER_TOO_SMALL;
                } else {
                    devCtx->Version = *verIn;
                    status = STATUS_SUCCESS;
                }
            }
            break;
        }

        case IOCTL_BTHX_QUERY_CAPABILITIES: {
            WDFMEMORY outMemory = NULL;
            size_t outSize = 0;
            PBTHX_CAPABILITIES caps = NULL;
            status = WdfRequestRetrieveOutputMemory(Request, &outMemory);
            if (NT_SUCCESS(status)) {
                caps = (PBTHX_CAPABILITIES)WdfMemoryGetBuffer(outMemory, &outSize);
                if (outSize < sizeof(BTHX_CAPABILITIES)) {
                    status = STATUS_BUFFER_TOO_SMALL;
                } else {
                    RtlZeroMemory(caps, sizeof(BTHX_CAPABILITIES));
                    // Leave room for a full controller-reported ACL packet
                    // (including its 4-byte HCI ACL header) up to 4 KiB.
                    // BthPort separately paces writes using HCI buffer credits.
                    caps->MaxAclTransferInSize = 4096;
                    // BthPort refuses to start unless the transport advertises
                    // HCI-bypass SCO support and at least one SCO channel.
                    caps->ScoSupport           = ScoSupportHCIBypass;
                    caps->MaxScoChannels       = 1;
                    caps->IsDeviceIdleCapable  = FALSE;
                    bytesReturned = sizeof(BTHX_CAPABILITIES);
                }
            }
            break;
        }

        case IOCTL_BTHX_WRITE_HCI: {
            // BthPort -> phone: queue until the bridge posts a READ.
            WDFMEMORY inMemory = NULL;
            PBTHX_HCI_READ_WRITE_CONTEXT inCtx = NULL;
            size_t inSize = 0;

            if (OutputBufferLength < sizeof(ULONG)) {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            status = WdfRequestRetrieveInputMemory(Request, &inMemory);
            if (NT_SUCCESS(status)) {
                inCtx = (PBTHX_HCI_READ_WRITE_CONTEXT)WdfMemoryGetBuffer(inMemory, &inSize);
                if (inSize < HCI_HDR_SIZE) status = STATUS_BUFFER_TOO_SMALL;
            }
            if (NT_SUCCESS(status)) {
                if (inCtx->DataLen > inSize - HCI_HDR_SIZE)
                    status = STATUS_BUFFER_TOO_SMALL;
            }
            if (NT_SUCCESS(status)) {
                status = WdfRequestForwardToIoQueue(Request, devCtx->BthWriteQueue);
                if (NT_SUCCESS(status)) {
                    DeliverQueuedWrites();
                    return;
                }
            }
            break;
        }

        case IOCTL_BTHX_READ_HCI: {
            // BthPort specifies which packet class it is waiting for.
            WDFMEMORY inMemory = NULL;
            size_t inSize = 0;
            UCHAR packetType;
            WDFQUEUE readQueue = NULL;

            status = WdfRequestRetrieveInputMemory(Request, &inMemory);
            if (NT_SUCCESS(status)) {
                PVOID inBuffer = WdfMemoryGetBuffer(inMemory, &inSize);
                if (inSize < sizeof(UCHAR)) {
                    status = STATUS_BUFFER_TOO_SMALL;
                } else {
                    // BTHX specifies this input as a UCHAR, even though the
                    // packet type constants are declared as a C enum.
                    packetType = *(PUCHAR)inBuffer;
                    if (packetType == HciPacketEvent) {
                        readQueue = devCtx->BthEventReadQueue;
                    } else if (packetType == HciPacketAclData) {
                        readQueue = devCtx->BthAclReadQueue;
                    } else {
                        status = STATUS_INVALID_PARAMETER;
                    }
                    if (NT_SUCCESS(status)) {
                        status = WdfRequestForwardToIoQueue(Request, readQueue);
                        if (NT_SUCCESS(status)) {
                            DeliverQueuedWrites();
                            DeliverQueuedIncoming();
                            return;
                        }
                    }
                }
            }
            break;
        }

        default:
            status = STATUS_INVALID_DEVICE_REQUEST;
            break;
    }

    KdPrint(("VBTH: IOCTL 0x%08X -> 0x%08X\n", IoControlCode, status));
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
                    DeliverQueuedWrites();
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
                status = QueueIncomingPacket(inCtx->Type, inCtx->Data, inCtx->DataLen);
                if (!NT_SUCCESS(status))
                    KdPrint(("VBTH: bridge inbound packet type=%u len=%lu -> 0x%08X\n",
                             inCtx->Type, inCtx->DataLen, status));
            }
        }
    } else if (IoControlCode == IOCTL_VBTH_BRIDGE_ENABLE_RADIO) {
        PULONG enabled = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(ULONG), (PVOID*)&enabled, NULL);
        if (NT_SUCCESS(status)) {
            status = (*enabled == 1) ? SetRadioPresent() :
                     (*enabled == 0) ? SetRadioAbsent() : STATUS_INVALID_PARAMETER;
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
    WDF_FILEOBJECT_CONFIG fileCfg;
    WDF_OBJECT_ATTRIBUTES fileAttrs;
    WDFQUEUE bridgeQueue;
    UNICODE_STRING ntDevName = RTL_CONSTANT_STRING(L"\\Device\\VirtualBthBridge");
    UNICODE_STRING dosSymLink = RTL_CONSTANT_STRING(L"\\DosDevices\\VirtualBthBridge");

    ctrlInit = WdfControlDeviceInitAllocate(Driver, &SDDL_DEVOBJ_SYS_ALL_ADM_ALL);
    if (ctrlInit == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = WdfDeviceInitAssignName(ctrlInit, &ntDevName);
    if (!NT_SUCCESS(status)) goto fail;

    WDF_FILEOBJECT_CONFIG_INIT(&fileCfg, WDF_NO_EVENT_CALLBACK,
                               WDF_NO_EVENT_CALLBACK, BridgeEvtFileCleanup);
    WDF_OBJECT_ATTRIBUTES_INIT(&fileAttrs);
    WdfDeviceInitSetFileObjectConfig(ctrlInit, &fileCfg, &fileAttrs);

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
    queueCfg.EvtIoCanceledOnQueue = QueueEvtIoCanceledOnQueue;
    WDF_OBJECT_ATTRIBUTES_INIT(&qattrs);
    qattrs.EvtCleanupCallback = BridgeQueueCleanup;
    status = WdfIoQueueCreate(ctrlDevice, &queueCfg, &qattrs, &bridgeQueue);
    if (!NT_SUCCESS(status)) goto fail;

    WdfSpinLockAcquire(g_Vbth.Lock);
    g_Vbth.BridgeReadQueue = bridgeQueue;
    g_Vbth.ControlDevice = ctrlDevice;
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
// Root-enumerated bus FDO. Its child PDO is the Bluetooth radio seen by BthPort.
//
NTSTATUS VirtualBthEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    NTSTATUS status;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES qattrs;
    WDF_IO_QUEUE_CONFIG queueCfg;
    WDF_CHILD_LIST_CONFIG childListCfg;
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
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

    WDF_CHILD_LIST_CONFIG_INIT(&childListCfg, sizeof(VBTH_CHILD_DESCRIPTION), VirtualBthEvtChildListCreateDevice);
    WdfFdoInitSetDefaultChildListConfig(DeviceInit, &childListCfg, WDF_NO_OBJECT_ATTRIBUTES);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDeviceReleaseHardware = MainDeviceReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    // This root-enumerated device is the bus FDO. Windows' Bluetooth stack
    // binds to the Bluetooth child PDO created below, not to this bus device.
    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_BUS_EXTENDER);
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
    queueCfg.EvtIoCanceledOnQueue = QueueEvtIoCanceledOnQueue;
    WDF_OBJECT_ATTRIBUTES_INIT(&qattrs);
    qattrs.EvtCleanupCallback = BthQueueCleanup;
    status = WdfIoQueueCreate(device, &queueCfg, &qattrs, &devCtx->BthEventReadQueue);
    if (!NT_SUCCESS(status)) return status;

    status = WdfIoQueueCreate(device, &queueCfg, &qattrs, &devCtx->BthAclReadQueue);
    if (!NT_SUCCESS(status)) return status;

    status = WdfIoQueueCreate(device, &queueCfg, &qattrs, &devCtx->BthWriteQueue);
    if (!NT_SUCCESS(status)) return status;

    WdfSpinLockAcquire(g_Vbth.Lock);
    g_Vbth.MainDevice = device;
    g_Vbth.ChildList = WdfFdoGetDefaultChildList(device);
    g_Vbth.BthEventReadQueue = devCtx->BthEventReadQueue;
    g_Vbth.BthAclReadQueue = devCtx->BthAclReadQueue;
    g_Vbth.BthWriteQueue = devCtx->BthWriteQueue;
    WdfSpinLockRelease(g_Vbth.Lock);

    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDFDRIVER driver;
    NTSTATUS status;

    WDF_DRIVER_CONFIG_INIT(&config, VirtualBthEvtDeviceAdd);
    config.EvtDriverUnload = VirtualBthEvtDriverUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, &driver);
    if (!NT_SUCCESS(status)) return status;

    status = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &g_Vbth.Lock);
    if (!NT_SUCCESS(status)) return status;

    InitializeListHead(&g_Vbth.InboundEventPackets);
    InitializeListHead(&g_Vbth.InboundAclPackets);

    return CreateControlDevice(driver);
}
