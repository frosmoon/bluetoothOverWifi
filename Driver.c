#include <ntddk.h>
#include <wdf.h>
#include <bthdef.h>
#include <bthxddi.h>

// Secondary Control Device IOCTLs for the User-Mode Wi-Fi Bridge
#define FILE_DEVICE_VBTH 0x8000
#define IOCTL_VBTH_BRIDGE_READ  CTL_CODE(FILE_DEVICE_VBTH, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VBTH_BRIDGE_WRITE CTL_CODE(FILE_DEVICE_VBTH, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _DEVICE_CONTEXT {
    WDFQUEUE BthReadQueue;     // Pended IRPs from BTHPORT waiting for HCI Events / ACL IN
    WDFQUEUE BridgeReadQueue;  // Pended IRPs from Python bridge waiting for HCI Commands / ACL OUT
    BTHX_VERSION Version;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetDeviceContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD VirtualBthEvtDeviceAdd;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL VirtualBthEvtIoDeviceControl;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BridgeEvtIoDeviceControl;

// Helper: Match a pended reader request with an incoming packet
NTSTATUS ForwardPacketToReader(WDFQUEUE ReaderQueue, UCHAR PacketType, PUCHAR Payload, ULONG PayloadLen) {
    WDFREQUEST readReq;
    NTSTATUS status = WdfIoQueueRetrieveNextRequest(ReaderQueue, &readReq);
    if (!NT_SUCCESS(status)) {
        return status; // No reader waiting right now (STATUS_NO_MORE_ENTRIES)
    }

    PBTHX_HCI_READ_WRITE_CONTEXT outCtx = NULL;
    size_t outBufSize = 0;
    status = WdfRequestRetrieveOutputBuffer(
        readReq,
        FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + PayloadLen,
        (PVOID*)&outCtx,
        &outBufSize
    );

    if (NT_SUCCESS(status)) {
        outCtx->DataLen = PayloadLen;
        outCtx->Type = PacketType;
        RtlCopyMemory(outCtx->Data, Payload, PayloadLen);
        WdfRequestCompleteWithInformation(
            readReq,
            STATUS_SUCCESS,
            FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + PayloadLen
        );
    } else {
        WdfRequestComplete(readReq, status);
    }
    return status;
}

// Handles BTHX IOCTLs from Microsoft's BTHPORT.SYS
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
                caps->MaxAclTransferInSize  = 1024;
                caps->MaxAclTransferOutSize = 1024;
                caps->MaxEventSize          = 260;
                caps->MaxScoChannels        = 0;
                caps->IsDeviceIdleCapable   = FALSE;
                caps->ScoSupport            = ScoSupportNone;
                bytesReturned = sizeof(BTHX_CAPABILITIES);
            }
            break;
        }

        case IOCTL_BTHX_WRITE_HCI: {
            // BTHPORT sending HCI Command (0x01) or ACL Data (0x02) -> Forward to User-Mode Bridge
            PBTHX_HCI_READ_WRITE_CONTEXT inCtx = NULL;
            status = WdfRequestRetrieveInputBuffer(
                Request,
                FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data),
                (PVOID*)&inCtx,
                NULL
            );
            if (NT_SUCCESS(status)) {
                ForwardPacketToReader(devCtx->BridgeReadQueue, inCtx->Type, inCtx->Data, inCtx->DataLen);
                bytesReturned = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + inCtx->DataLen;
                status = STATUS_SUCCESS;
            }
            break;
        }

        case IOCTL_BTHX_READ_HCI: {
            // BTHPORT asking for incoming HCI Event (0x04) or ACL Data (0x02) -> Pend request
            status = WdfRequestForwardToIoQueue(Request, devCtx->BthReadQueue);
            if (NT_SUCCESS(status)) {
                return; // Completed asynchronously when Android sends data
            }
            break;
        }

        default:
            status = STATUS_INVALID_DEVICE_REQUEST;
            break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

// Handles Control Device IOCTLs from User-Mode Wi-Fi Bridge (\\.\VirtualBthBridge)
VOID BridgeEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
) {
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    WDFDEVICE ctrlDevice = WdfIoQueueGetDevice(Queue);
    PDEVICE_CONTEXT devCtx = *(PDEVICE_CONTEXT*)WdfObjectGetTypedContext(ctrlDevice, DEVICE_CONTEXT);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

    if (IoControlCode == IOCTL_VBTH_BRIDGE_READ) {
        // User-mode bridge waiting for outgoing HCI Commands from Windows
        status = WdfRequestForwardToIoQueue(Request, devCtx->BridgeReadQueue);
        if (NT_SUCCESS(status)) {
            return;
        }
    } else if (IoControlCode == IOCTL_VBTH_BRIDGE_WRITE) {
        // User-mode bridge injecting incoming HCI Events / ACL Data from Android -> BTHPORT
        PBTHX_HCI_READ_WRITE_CONTEXT inCtx = NULL;
        status = WdfRequestRetrieveInputBuffer(
            Request,
            FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data),
            (PVOID*)&inCtx,
            NULL
        );
        if (NT_SUCCESS(status)) {
            ForwardPacketToReader(devCtx->BthReadQueue, inCtx->Type, inCtx->Data, inCtx->DataLen);
            status = STATUS_SUCCESS;
        }
    }

    WdfRequestComplete(Request, status);
}

NTSTATUS VirtualBthEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit) {
    NTSTATUS status;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDFDEVICE device;

    // 1. Create the PnP Bluetooth FDO (binds to BTHPORT.SYS)
    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_BLUETOOTH);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DEVICE_CONTEXT);

    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) return status;

    PDEVICE_CONTEXT devCtx = GetDeviceContext(device);

    // Default IOCTL queue for BTHPORT.SYS
    WDF_IO_QUEUE_CONFIG queueCfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueCfg, WdfIoQueueDispatchParallel);
    queueCfg.EvtIoDeviceControl = VirtualBthEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &queueCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) return status;

    // Manual queues for pended reads
    WDF_IO_QUEUE_CONFIG manualCfg;
    WDF_IO_QUEUE_CONFIG_INIT(&manualCfg, WdfIoQueueDispatchManual);
    status = WdfIoQueueCreate(device, &manualCfg, WDF_NO_OBJECT_ATTRIBUTES, &devCtx->BthReadQueue);
    if (!NT_SUCCESS(status)) return status;

    status = WdfIoQueueCreate(device, &manualCfg, WDF_NO_OBJECT_ATTRIBUTES, &devCtx->BridgeReadQueue);
    if (!NT_SUCCESS(status)) return status;

    // 2. Create a Sideband Control Device (\\.\VirtualBthBridge) for User-Mode Wi-Fi access
    DECLARE_CONST_UNICODE_STRING(ntDevName, L"\\Device\\VirtualBthBridge");
    DECLARE_CONST_UNICODE_STRING(dosSymLink, L"\\DosDevices\\VirtualBthBridge");

    PWDFDEVICE_INIT ctrlInit = WdfControlDeviceInitAllocate(Driver, &SDDL_DEVOBJ_SYS_ALL_ADM_ALL);
    if (ctrlInit) {
        WdfDeviceInitAssignName(ctrlInit, &ntDevName);
        WDF_OBJECT_ATTRIBUTES ctrlAttrs;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&ctrlAttrs, PDEVICE_CONTEXT);

        WDFDEVICE ctrlDevice;
        if (NT_SUCCESS(WdfDeviceCreate(&ctrlInit, &ctrlAttrs, &ctrlDevice))) {
            *(PDEVICE_CONTEXT*)WdfObjectGetTypedContext(ctrlDevice, DEVICE_CONTEXT) = devCtx;
            WdfDeviceCreateSymbolicLink(ctrlDevice, &dosSymLink);

            WDF_IO_QUEUE_CONFIG ctrlQueueCfg;
            WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&ctrlQueueCfg, WdfIoQueueDispatchParallel);
            ctrlQueueCfg.EvtIoDeviceControl = BridgeEvtIoDeviceControl;
            WdfIoQueueCreate(ctrlDevice, &ctrlQueueCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);

            WdfControlFinishInitializing(ctrlDevice);
        }
    }

    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, VirtualBthEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}